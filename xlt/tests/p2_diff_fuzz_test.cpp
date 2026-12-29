// SPDX-License-Identifier: MIT
/*
 * p2_diff_fuzz_test.cpp — M1.30b: interpreter vs JIT differential fuzzer.
 *
 * Every case (a randomly generated encoding from a kernel-reachable instruction
 * template, or an instruction sampled from the -6067 eh/rsa KAT reachable
 * kernelcache functions) is executed twice with identical random state:
 *   - P2 interpreter: P2Engine::step_one()
 *   - JIT:            LibXlt::run() up to a trailing hlt
 * and the GP/FP/SIMD registers, NZCV, SP, data-region memory and the
 * out-of-RAM mirror (read_mem/write_mem callbacks) are compared.
 *
 * A mismatch means the two engine paths disagree; either one may be wrong
 * (TCG is the oracle, see reports/M1.30-interp-jit-diff.md).
 *
 * Fixed seed (override with XLT_DIFF_SEED), deterministic.
 */
#include "libxlt.h"
#include "p2.h"
#include "xlt.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace
{

using namespace xlt;

int g_checks = 0;
int g_failures = 0;
int g_printed = 0;

constexpr uint64_t kRamBase = 0x70000000ULL;
constexpr uint64_t kRamSize = 0x100000ULL;
constexpr uint64_t kCodeBase = 0x70001000ULL;
constexpr uint64_t kData = 0x70040000ULL;
constexpr uint64_t kDataSize = 0x4000ULL;
constexpr uint32_t kHlt = 0xd4400000u;
constexpr size_t kMirrorSize = 0x4000;

uint8_t *g_ram = nullptr;
uint8_t g_mirror[kMirrorSize];

uint64_t read_mem(void *, uint64_t addr, unsigned size)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < size; ++i)
        v |= static_cast<uint64_t>(g_mirror[(addr + i) & (kMirrorSize - 1)]) << (8 * i);
    return v;
}
void write_mem(void *, uint64_t addr, uint64_t value, unsigned size)
{
    for (unsigned i = 0; i < size; ++i)
        g_mirror[(addr + i) & (kMirrorSize - 1)] = static_cast<uint8_t>(value >> (8 * i));
}
void semihost(void *, CpuRegs *regs) { regs->halted = 1; }
void fatal(void *, const char *msg, int code)
{
    std::fprintf(stderr, "FATAL %s (%d)\n", msg != nullptr ? msg : "?", code);
    std::abort();
}

struct Rng {
    uint64_t s;
    explicit Rng(uint64_t seed) : s(seed) {}
    uint64_t next()
    {
        uint64_t z = (s += 0x9e3779b97f4a7c15ULL);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        return z ^ (z >> 31);
    }
    uint64_t range(uint64_t n) { return next() % n; }
    void fill(uint8_t *p, size_t n)
    {
        size_t i = 0;
        for (; i + 8 <= n; i += 8) {
            uint64_t v = next();
            std::memcpy(p + i, &v, 8);
        }
        if (i < n) {
            uint64_t v = next();
            std::memcpy(p + i, &v, n - i);
        }
    }
};

struct GenCtx {
    Rng &r;
    int base_reg;
    uint64_t base_value;
    explicit GenCtx(Rng &rng) : r(rng), base_reg(-1), base_value(0) {}
};

uint32_t reg(Rng &r) { return static_cast<uint32_t>(r.range(31)); } /* x0..x30 */
uint32_t reg_not(Rng &r, uint32_t a, uint32_t b = 0xff, uint32_t c = 0xff)
{
    uint32_t x = reg(r);
    for (int i = 0; i < 40 && (x == a || x == b || x == c); ++i)
        x = (x + 1) % 31;
    return x;
}
uint64_t data_base(Rng &r)
{
    /* 0x600..0x35f0: any template displacement (±0x200, imm12*size ≤ 0x3f8,
     * pair ±0x200) stays inside the 16K data region. */
    return kData + 0x600 + r.range((0x3600 - 0x600) / 16) * 16;
}

/* ---- bitfield helpers ---- */
uint32_t bitfield(GenCtx &c, uint32_t base64, uint32_t base32, bool bfi_pattern)
{
    Rng &r = c.r;
    uint32_t rd = reg(r), rn = reg(r);
    uint32_t sf = static_cast<uint32_t>(r.next() & 1);
    uint32_t bits = sf ? 64 : 32;
    uint32_t w = 1 + static_cast<uint32_t>(r.range(bits));
    uint32_t lsb = static_cast<uint32_t>(r.range(bits));
    if (lsb + w > bits)
        w = bits - lsb;
    uint32_t immr, imms;
    if (bfi_pattern) {
        immr = (bits - lsb) & (bits - 1);
        imms = w - 1;
    } else {
        immr = lsb;
        imms = lsb + w - 1;
    }
    return (sf ? base64 : base32) | (immr << 16) | (imms << 10) | (rn << 5) | rd;
}

/* ---- templates ---- */
uint32_t g_extr(GenCtx &c)
{
    Rng &r = c.r;
    uint32_t sf = static_cast<uint32_t>(r.next() & 1);
    uint32_t bits = sf ? 64 : 32;
    uint32_t rd = reg(r), rn = reg(r), rm = reg(r);
    uint32_t lsb = static_cast<uint32_t>(r.range(bits));
    return (sf ? 0x93c00000u : 0x13800000u) | (rm << 16) | (lsb << 10) | (rn << 5) | rd;
}
uint32_t g_sext(GenCtx &c)
{
    Rng &r = c.r;
    uint32_t sf = static_cast<uint32_t>(r.next() & 1);
    static const uint32_t widths[3] = {8, 16, 32};
    uint32_t w = widths[r.range(3)];
    if (w == 32 && !sf)
        w = 16;
    uint32_t rd = reg(r), rn = reg(r);
    return (sf ? 0x93400000u : 0x13000000u) | ((w - 1) << 10) | (rn << 5) | rd;
}
uint32_t g_sbfm(GenCtx &c) { return bitfield(c, 0x93400000u, 0x13000000u, false); }
uint32_t g_ubfm(GenCtx &c) { return bitfield(c, 0xd3400000u, 0x53000000u, false); }
uint32_t g_bfxil(GenCtx &c) { return bitfield(c, 0xb3400000u, 0x33000000u, false); }
uint32_t g_bfi(GenCtx &c) { return bitfield(c, 0xb3400000u, 0x33000000u, true); }

uint32_t g_add_ext(GenCtx &c)
{
    Rng &r = c.r;
    uint32_t sf = static_cast<uint32_t>(r.next() & 1);
    uint32_t op = static_cast<uint32_t>(r.next() & 1), S = static_cast<uint32_t>(r.next() & 1);
    uint32_t rd = reg(r), rn = reg(r), rm = reg(r);
    uint32_t option = static_cast<uint32_t>(r.range(8));
    uint32_t imm3 = static_cast<uint32_t>(r.range(5));
    uint32_t base = sf ? 0x8b200000u : 0x0b200000u;
    if (op)
        base |= 0x40000000u;
    if (S)
        base |= 0x20000000u;
    return base | (rm << 16) | (option << 13) | (imm3 << 10) | (rn << 5) | rd;
}
uint32_t g_add_shift(GenCtx &c)
{
    Rng &r = c.r;
    uint32_t sf = static_cast<uint32_t>(r.next() & 1);
    uint32_t op = static_cast<uint32_t>(r.next() & 1), S = static_cast<uint32_t>(r.next() & 1);
    uint32_t rd = reg(r), rn = reg(r), rm = reg(r);
    uint32_t shift = static_cast<uint32_t>(r.range(3));
    uint32_t imm6 = static_cast<uint32_t>(r.range(sf ? 64 : 32));
    uint32_t base = sf ? 0x8b000000u : 0x0b000000u;
    if (op)
        base |= 0x40000000u;
    if (S)
        base |= 0x20000000u;
    return base | (shift << 22) | (rm << 16) | (imm6 << 10) | (rn << 5) | rd;
}
uint32_t g_adc(GenCtx &c)
{
    Rng &r = c.r;
    uint32_t sf = static_cast<uint32_t>(r.next() & 1);
    uint32_t op = static_cast<uint32_t>(r.next() & 1), S = static_cast<uint32_t>(r.next() & 1);
    uint32_t rd = reg(r), rn = reg(r), rm = reg(r);
    uint32_t base = sf ? 0x9a000000u : 0x1a000000u;
    if (op)
        base |= 0x40000000u;
    if (S)
        base |= 0x20000000u;
    return base | (rm << 16) | (rn << 5) | rd;
}
uint32_t g_condsel(GenCtx &c)
{
    Rng &r = c.r;
    uint32_t sf = static_cast<uint32_t>(r.next() & 1);
    uint32_t invert = static_cast<uint32_t>(r.next() & 1), neg = static_cast<uint32_t>(r.next() & 1);
    uint32_t rd = reg(r), rn = reg(r), rm = reg(r);
    uint32_t cond = static_cast<uint32_t>(r.range(16));
    uint32_t base = (sf ? 0x9a800000u : 0x1a800000u) | (invert << 30) | (neg << 10);
    return base | (rm << 16) | (cond << 12) | (rn << 5) | rd;
}
uint32_t ccmp_common(GenCtx &c, bool imm_form)
{
    Rng &r = c.r;
    uint32_t sf = static_cast<uint32_t>(r.next() & 1);
    uint32_t op = static_cast<uint32_t>(r.next() & 1); /* 1 = cm? ccmp is ccmp=bit30=1? see bases */
    uint32_t rn = reg(r);
    uint32_t cond = static_cast<uint32_t>(r.range(16));
    uint32_t nzcv = static_cast<uint32_t>(r.range(16));
    /* ccmp base 0x7a400000|sf<<31; ccmn = ccmp & ~0x40000000 */
    uint32_t base = (sf ? 0xfa400000u : 0x7a400000u);
    if (!op)
        base &= ~0x40000000u;
    uint32_t w = base | (cond << 12) | (rn << 5) | nzcv;
    if (imm_form) {
        w |= 0x800u;
        w |= static_cast<uint32_t>(r.range(32)) << 16;
    } else {
        w |= reg(r) << 16;
    }
    return w;
}
uint32_t g_ccmp_reg(GenCtx &c) { return ccmp_common(c, false); }
uint32_t g_ccmp_imm(GenCtx &c) { return ccmp_common(c, true); }

uint32_t g_madd(GenCtx &c)
{
    Rng &r = c.r;
    uint32_t sf = static_cast<uint32_t>(r.next() & 1);
    uint32_t sub = static_cast<uint32_t>(r.next() & 1);
    uint32_t rd = reg(r), rn = reg(r), rm = reg(r), ra = reg(r);
    return (sf ? 0x9b000000u : 0x1b000000u) | (sub << 15) | (rm << 16) | (ra << 10) | (rn << 5) | rd;
}
uint32_t g_mulh(GenCtx &c)
{
    Rng &r = c.r;
    uint32_t sm = static_cast<uint32_t>(r.next() & 1);
    uint32_t rd = reg(r), rn = reg(r), rm = reg(r);
    return (sm ? 0x9b400000u : 0x9bc00000u) | (rm << 16) | (31u << 10) | (rn << 5) | rd;
}
uint32_t g_div(GenCtx &c)
{
    Rng &r = c.r;
    uint32_t sf = static_cast<uint32_t>(r.next() & 1);
    uint32_t sdiv = static_cast<uint32_t>(r.next() & 1);
    uint32_t rd = reg(r), rn = reg(r), rm = reg(r);
    uint32_t base = (sf ? 0x9ac00000u : 0x1ac00000u) | (sdiv ? 0xc00u : 0x800u);
    return base | (rm << 16) | (rn << 5) | rd;
}
uint32_t g_dp1(GenCtx &c)
{
    Rng &r = c.r;
    uint32_t sf = static_cast<uint32_t>(r.next() & 1);
    /* opcode bits 14:10: 0 rbit, 1 rev16, 2 rev(W)/rev32(X), 3 rev(X), 4 clz */
    uint32_t pick = static_cast<uint32_t>(r.range(5));
    uint32_t op;
    switch (pick) {
    case 0: op = 0; break;
    case 1: op = 1; break;
    case 2: op = 2; break;
    case 3: op = 3; if (!sf) { sf = 1; } break; /* rev64 only; op2 for W */
    default: op = 4; break;
    }
    uint32_t rd = reg(r), rn = reg(r);
    uint32_t base = (sf ? 0xdac00000u : 0x5ac00000u) | (op << 10);
    return base | (rn << 5) | rd;
}
uint32_t g_rbit(GenCtx &c)
{
    Rng &r = c.r;
    uint32_t sf = static_cast<uint32_t>(r.next() & 1);
    uint32_t rd = reg(r), rn = reg(r);
    return (sf ? 0xdac00000u : 0x5ac00000u) | (rn << 5) | rd;
}
uint32_t g_movi(GenCtx &c)
{
    Rng &r = c.r;
    uint32_t rd = reg(r);
    uint32_t imm8 = static_cast<uint32_t>(r.next() & 0xffu);
    uint32_t kind = static_cast<uint32_t>(r.range(10));
    uint32_t q = static_cast<uint32_t>(r.next() & 1), op = 0, cmode = 0, o2 = 0;
    if (kind < 5) {
        static const uint32_t cm[8] = {0, 2, 4, 6, 8, 10, 12, 13};
        cmode = cm[r.range(7)];
        op = static_cast<uint32_t>(r.next() & 1);
    } else if (kind < 7) {
        cmode = 15; op = 0; /* FMOV 32-bit */
    } else if (kind < 9) {
        cmode = 15; op = 1; q = 1; /* FMOV 64-bit */
    } else {
        cmode = 15; op = 0; o2 = 1; /* FMOV half */
    }
    return (q << 30) | (op << 29) | 0x0f000400u | (((imm8 >> 5) & 7u) << 16) |
           (cmode << 12) | (o2 << 11) | ((imm8 & 31u) << 5) | rd;
}
uint32_t g_pacga(GenCtx &c)
{
    Rng &r = c.r;
    uint32_t rd = reg(r), rn = reg(r), rm = reg(r);
    return 0x9ac03000u | (rm << 16) | (rn << 5) | rd;
}
uint32_t g_shift_reg(GenCtx &c)
{
    Rng &r = c.r;
    uint32_t sf = static_cast<uint32_t>(r.next() & 1);
    uint32_t op = static_cast<uint32_t>(8 + r.range(4));
    uint32_t rd = reg(r), rn = reg(r), rm = reg(r);
    uint32_t base = (sf ? 0x9ac00000u : 0x1ac00000u) | (op << 10);
    return base | (rm << 16) | (rn << 5) | rd;
}
uint32_t g_shift_imm(GenCtx &c)
{
    Rng &r = c.r;
    uint32_t sf = static_cast<uint32_t>(r.next() & 1);
    uint32_t bits = sf ? 64 : 32;
    uint32_t kind = static_cast<uint32_t>(r.range(3)); /* lsl/lsr/asr */
    uint32_t rd = reg(r), rn = reg(r);
    uint32_t s = static_cast<uint32_t>(r.range(bits));
    uint32_t w;
    if (kind == 0) { /* lsl: UBFM immr=(bits-s)&(bits-1), imms=bits-1-s */
        w = (sf ? 0xd3400000u : 0x53000000u) | (((bits - s) & (bits - 1)) << 16) |
            ((bits - 1 - s) << 10);
    } else if (kind == 1) { /* lsr: UBFM immr=s, imms=bits-1 */
        w = (sf ? 0xd3400000u : 0x53000000u) | (s << 16) | ((bits - 1) << 10);
    } else { /* asr: SBFM immr=s, imms=bits-1 */
        w = (sf ? 0x93400000u : 0x13000000u) | (s << 16) | ((bits - 1) << 10);
    }
    return w | (rn << 5) | rd;
}
uint32_t g_vlogic(GenCtx &c)
{
    Rng &r = c.r;
    uint32_t q = static_cast<uint32_t>(r.next() & 1), u = static_cast<uint32_t>(r.next() & 1);
    uint32_t variant = static_cast<uint32_t>(r.range(4));
    uint32_t rd = reg(r), rn = reg(r), rm = reg(r);
    uint32_t base = 0x0e201c00u | (q << 30) | (u << 29) | (variant << 22);
    return base | (rm << 16) | (rn << 5) | rd;
}
uint32_t g_addp(GenCtx &c)
{
    Rng &r = c.r;
    uint32_t q = static_cast<uint32_t>(r.next() & 1), sz = static_cast<uint32_t>(r.range(3));
    uint32_t rd = reg(r), rn = reg(r), rm = reg(r);
    return 0x0e20bc00u | (q << 30) | (sz << 22) | (rm << 16) | (rn << 5) | rd;
}
uint32_t g_zipuzptrn(GenCtx &c)
{
    Rng &r = c.r;
    static const uint32_t ops[6] = {15, 7, 3, 11, 5, 13}; /* zip2,zip1,uzp1,uzp2,trn1,trn2 */
    uint32_t q = static_cast<uint32_t>(r.next() & 1), sz = static_cast<uint32_t>(r.range(3));
    uint32_t op = ops[r.range(6)];
    uint32_t rd = reg(r), rn = reg(r), rm = reg(r);
    return 0x0e000000u | (q << 30) | (sz << 22) | (rm << 16) | (op << 11) | (rn << 5) | rd;
}
uint32_t g_ushl(GenCtx &c)
{
    Rng &r = c.r;
    uint32_t q = static_cast<uint32_t>(r.next() & 1), u = static_cast<uint32_t>(r.next() & 1);
    uint32_t sz = static_cast<uint32_t>(r.range(3));
    uint32_t rd = reg(r), rn = reg(r), rm = reg(r);
    return 0x0e204400u | (q << 30) | (u << 29) | (sz << 22) | (rm << 16) | (rn << 5) | rd;
}
uint32_t g_ext(GenCtx &c)
{
    Rng &r = c.r;
    uint32_t q = static_cast<uint32_t>(r.next() & 1);
    uint32_t imm4 = static_cast<uint32_t>(r.range(q ? 16 : 8));
    uint32_t rd = reg(r), rn = reg(r), rm = reg(r);
    return 0x2e000000u | (q << 30) | (rm << 16) | (imm4 << 11) | (rn << 5) | rd;
}
uint32_t g_dup_elem(GenCtx &c)
{
    Rng &r = c.r;
    static const uint32_t enc[8][2] = {
        {0x0e000400u, 8},  {0x4e000400u, 16}, /* .8b/.16b: lanes 8/16 */
        {0x0e000400u, 4},  {0x4e000400u, 8},  /* .4h/.8h */
        {0x0e000400u, 2},  {0x4e000400u, 4},  /* .2s/.4s */
        {0x4e000400u, 2},  {0x4e000400u, 2},  /* .2d only Q=1 (second unused) */
    };
    uint32_t pick = static_cast<uint32_t>(r.range(7));
    uint32_t base, lanes, size;
    if (pick == 6) { base = 0x4e000400u; lanes = 2; size = 3; }
    else { base = enc[pick][0]; lanes = enc[pick][1]; size = pick / 2; }
    uint32_t index = static_cast<uint32_t>(r.range(lanes));
    uint32_t imm5 = (index << (size + 1)) | (1u << size);
    uint32_t rd = reg(r), rn = reg(r);
    return base | (imm5 << 16) | (rn << 5) | rd;
}
uint32_t g_dup_gen(GenCtx &c)
{
    Rng &r = c.r;
    uint32_t size = static_cast<uint32_t>(r.range(4)); /* 0 b,1 h,2 s,3 d */
    uint32_t q = (size == 3) ? 1u : static_cast<uint32_t>(r.next() & 1);
    uint32_t rd = reg(r), rn = reg(r);
    return 0x0e000c00u | (q << 30) | ((1u << size) << 16) | (rn << 5) | rd;
}
uint32_t g_tbl(GenCtx &c)
{
    Rng &r = c.r;
    uint32_t q = static_cast<uint32_t>(r.next() & 1);
    uint32_t len = 1 + static_cast<uint32_t>(r.range(4));
    if (len > 4)
        len = 4;
    uint32_t tbx = static_cast<uint32_t>(r.next() & 1);
    uint32_t rd = reg(r), rm = reg(r);
    uint32_t rn = static_cast<uint32_t>(r.range(32 - len));
    return 0x0e000000u | (q << 30) | ((len - 1) << 13) | (tbx << 12) | (rm << 16) |
           (rn << 5) | rd;
}
uint32_t g_aes(GenCtx &c)
{
    Rng &r = c.r;
    static const uint32_t bases[4] = {0x4e284800u, 0x4e285800u, 0x4e286800u, 0x4e287800u};
    uint32_t base = bases[r.range(4)];
    uint32_t rd = reg(r), rn = reg(r);
    return base | (rn << 5) | rd;
}
uint32_t g_sha3(GenCtx &c)
{
    Rng &r = c.r;
    uint32_t inst = static_cast<uint32_t>(r.range(7));
    uint32_t rd = reg(r), rn = reg(r), rm = reg(r);
    return 0x5e000000u | (inst << 12) | (rm << 16) | (rn << 5) | rd;
}
uint32_t g_sha2(GenCtx &c)
{
    Rng &r = c.r;
    uint32_t inst = static_cast<uint32_t>(r.range(3));
    uint32_t rd = reg(r), rn = reg(r);
    return 0x5e280800u | (inst << 12) | (rn << 5) | rd;
}

/* ---- memory templates ---- */
void pick_mem_regs(Rng &r, uint32_t &rt, uint32_t &rn, uint32_t &rt2)
{
    rt = reg(r);
    rn = reg_not(r, rt);
    rt2 = reg_not(r, rt, rn);
}
struct MemKind {
    uint32_t size, opc;
};
MemKind pick_gpr_mem(Rng &r)
{
    uint32_t mode = static_cast<uint32_t>(r.range(3));
    uint32_t size = static_cast<uint32_t>(r.range(4));
    uint32_t opc;
    if (mode == 0) {
        opc = 0;
    } else if (mode == 1) {
        opc = 1;
    } else {
        if (size >= 3) {
            size = static_cast<uint32_t>(r.range(3));
            if (size == 2)
                opc = 2;
            else
                opc = 2 + static_cast<uint32_t>(r.next() & 1);
        } else if (size == 2) {
            opc = 2;
        } else {
            opc = 2 + static_cast<uint32_t>(r.next() & 1);
        }
    }
    return {size, opc};
}
uint32_t g_ldr_imm(GenCtx &c)
{
    Rng &r = c.r;
    MemKind mk = pick_gpr_mem(r);
    uint32_t rt, rn, dummy;
    pick_mem_regs(r, rt, rn, dummy);
    uint32_t imm = static_cast<uint32_t>(r.range(0x40));
    c.base_reg = static_cast<int>(rn);
    c.base_value = data_base(r);
    return 0x39000000u | (mk.size << 30) | (mk.opc << 22) | (imm << 10) | (rn << 5) | rt;
}
uint32_t g_ldr_unscaled(GenCtx &c)
{
    Rng &r = c.r;
    MemKind mk = pick_gpr_mem(r);
    uint32_t rt, rn, dummy;
    pick_mem_regs(r, rt, rn, dummy);
    uint32_t imm9 = static_cast<uint32_t>(r.range(0x100)) - 0x80u;
    c.base_reg = static_cast<int>(rn);
    c.base_value = data_base(r);
    return 0x38000000u | (mk.size << 30) | (mk.opc << 22) | ((imm9 & 0x1ffu) << 12) |
           (rn << 5) | rt;
}
uint32_t g_ldr_wb(GenCtx &c, uint32_t mode)
{
    Rng &r = c.r;
    MemKind mk = pick_gpr_mem(r);
    uint32_t rt, rn, dummy;
    pick_mem_regs(r, rt, rn, dummy);
    uint32_t imm9 = static_cast<uint32_t>(r.range(0x80)) - 0x40u;
    c.base_reg = static_cast<int>(rn);
    c.base_value = data_base(r);
    return 0x38000000u | (mk.size << 30) | (mk.opc << 22) | (mode << 10) |
           ((imm9 & 0x1ffu) << 12) | (rn << 5) | rt;
}
uint32_t g_ldr_pre(GenCtx &c) { return g_ldr_wb(c, 3); }
uint32_t g_ldr_post(GenCtx &c) { return g_ldr_wb(c, 1); }
uint32_t g_ldp(GenCtx &c)
{
    Rng &r = c.r;
    uint32_t is64 = static_cast<uint32_t>(r.next() & 1); /* 1 = x */
    uint32_t load = static_cast<uint32_t>(r.next() & 1);
    uint32_t variant = static_cast<uint32_t>(r.range(4)); /* 0 off,1 pre,2 post,3 nop */
    uint32_t rt, rn, rt2;
    pick_mem_regs(r, rt, rn, rt2);
    uint32_t imm7 = static_cast<uint32_t>(r.range(0x21)) - 0x10u;
    uint32_t base;
    if (variant == 0)
        base = is64 ? 0xa9000000u : 0x29000000u;
    else if (variant == 1)
        base = is64 ? 0xa9800000u : 0x29800000u;
    else if (variant == 2)
        base = is64 ? 0xa8800000u : 0x28800000u;
    else
        base = is64 ? 0xa8000000u : 0x28000000u;
    if (load)
        base |= 0x00400000u;
    c.base_reg = static_cast<int>(rn);
    c.base_value = data_base(r);
    return base | ((imm7 & 0x7fu) << 15) | (rt2 << 10) | (rn << 5) | rt;
}
uint32_t g_vldr_imm(GenCtx &c)
{
    Rng &r = c.r;
    uint32_t load = static_cast<uint32_t>(r.next() & 1);
    uint32_t rt, rn, dummy;
    pick_mem_regs(r, rt, rn, dummy);
    uint32_t imm = static_cast<uint32_t>(r.range(0x30));
    c.base_reg = static_cast<int>(rn);
    c.base_value = data_base(r);
    return (load ? 0x3dc00000u : 0x3d800000u) | (imm << 10) | (rn << 5) | rt;
}
uint32_t g_vldr_wb(GenCtx &c, uint32_t mode)
{
    Rng &r = c.r;
    uint32_t load = static_cast<uint32_t>(r.next() & 1);
    uint32_t rt, rn, dummy;
    pick_mem_regs(r, rt, rn, dummy);
    uint32_t imm9 = static_cast<uint32_t>(r.range(0x20)) - 0x10u; /* -16..15, scale not required */
    imm9 <<= 4;
    imm9 = (imm9 & 0x1ffu);
    c.base_reg = static_cast<int>(rn);
    c.base_value = data_base(r);
    return (load ? 0x3cc00000u : 0x3c800000u) | (mode << 10) | (imm9 << 12) | (rn << 5) | rt;
}
uint32_t g_vldr_unscaled(GenCtx &c) { return g_vldr_wb(c, 0); }
uint32_t g_vldr_pre(GenCtx &c) { return g_vldr_wb(c, 3); }
uint32_t g_vldr_post(GenCtx &c) { return g_vldr_wb(c, 1); }
uint32_t g_vpair(GenCtx &c)
{
    Rng &r = c.r;
    uint32_t load = static_cast<uint32_t>(r.next() & 1);
    uint32_t variant = static_cast<uint32_t>(r.range(4));
    uint32_t rt, rn, rt2;
    pick_mem_regs(r, rt, rn, rt2);
    uint32_t imm7 = static_cast<uint32_t>(r.range(0x21)) - 0x10u;
    uint32_t base;
    static const uint32_t st_b[4] = {0xad000000u, 0xad800000u, 0xac800000u, 0xac000000u};
    static const uint32_t ld_b[4] = {0xad400000u, 0xadc00000u, 0xacc00000u, 0xac400000u};
    base = load ? ld_b[variant] : st_b[variant];
    c.base_reg = static_cast<int>(rn);
    c.base_value = data_base(r);
    return base | ((imm7 & 0x7fu) << 15) | (rt2 << 10) | (rn << 5) | rt;
}


/* LSE atomics (LDADD/LDCLR/LDEOR/LDSET/LDSMAX/LDSMIN/LDUMAX/LDUMIN/SWP) and
 * CAS/CASP: kernel locks and refcounts use them heavily (vm_map/kext save). */
uint32_t g_lse_at(GenCtx &c)
{
    Rng &r = c.r;
    uint32_t rs = reg(r);
    uint32_t rn = reg_not(r, rs);
    uint32_t rt = reg(r);
    uint32_t size = 2u + static_cast<uint32_t>(r.next() & 1); /* 4 or 8 bytes */
    uint32_t opc = static_cast<uint32_t>(r.range(9));          /* 0..8 */
    uint32_t acq = static_cast<uint32_t>(r.next() & 1) << 23;
    uint32_t rel = static_cast<uint32_t>(r.next() & 1) << 22;
    c.base_reg = static_cast<int>(rn);
    c.base_value = data_base(r);
    return (size << 30) | 0x38200000u | acq | rel | (rs << 16) | (opc << 12) | (rn << 5) | rt;
}
uint32_t g_lse_cas(GenCtx &c)
{
    Rng &r = c.r;
    uint32_t rs = reg(r);
    uint32_t rn = reg_not(r, rs);
    uint32_t rt = reg(r);
    uint32_t size = 2u + static_cast<uint32_t>(r.next() & 1);
    uint32_t acq = static_cast<uint32_t>(r.next() & 1) << 22;
    uint32_t rel = static_cast<uint32_t>(r.next() & 1) << 15;
    c.base_reg = static_cast<int>(rn);
    c.base_value = data_base(r);
    return (size << 30) | 0x08a07c00u | acq | rel | (rs << 16) | (rn << 5) | rt;
}
uint32_t g_lse_casp(GenCtx &c)
{
    Rng &r = c.r;
    uint32_t rs = 2u * static_cast<uint32_t>(r.range(15));
    uint32_t rt = 2u * static_cast<uint32_t>(r.range(15));
    uint32_t rn = reg(r);
    while (rn == rs || rn == rs + 1 || rn == rt || rn == rt + 1)
        rn = (rn + 1) % 31;
    uint32_t sixty4 = static_cast<uint32_t>(r.next() & 1); /* bit30: 0=w pair,1=x pair */
    uint32_t acq = static_cast<uint32_t>(r.next() & 1) << 22;
    uint32_t rel = static_cast<uint32_t>(r.next() & 1) << 15;
    c.base_reg = static_cast<int>(rn);
    c.base_value = data_base(r);
    return (sixty4 << 30) | 0x08207c00u | acq | rel | (rs << 16) | (rn << 5) | rt;
}


/* Exclusive / acquire-release forms: kernel spinlocks, refcounts, pmap and
 * vm_map use LDXR/STXR, LDAXR/STLXR and LDAR/STLR. */
uint32_t g_excl_ld(GenCtx &c)
{
    Rng &r = c.r;
    uint32_t size = static_cast<uint32_t>(r.range(4));
    uint32_t acq = static_cast<uint32_t>(r.next() & 1) << 15;
    uint32_t pair = static_cast<uint32_t>(r.next() & 1);
    uint32_t rt = reg(r);
    uint32_t rn = reg_not(r, rt);
    if (pair) {
        if (size < 2)
            size = 2 + static_cast<uint32_t>(r.next() & 1);
        rt = 2u * static_cast<uint32_t>(r.range(15));
        rn = reg(r);
        while (rn == rt || rn == rt + 1)
            rn = (rn + 1) % 31;
        c.base_reg = static_cast<int>(rn);
        c.base_value = data_base(r);
        return (size << 30) | 0x087f0000u | acq | ((rt + 1) << 10) | (rn << 5) | rt;
    }
    c.base_reg = static_cast<int>(rn);
    c.base_value = data_base(r);
    return (size << 30) | 0x085f7c00u | acq | (rn << 5) | rt;
}
uint32_t g_excl_st(GenCtx &c)
{
    Rng &r = c.r;
    uint32_t size = static_cast<uint32_t>(r.range(4));
    uint32_t acq = static_cast<uint32_t>(r.next() & 1) << 15;
    uint32_t pair = static_cast<uint32_t>(r.next() & 1);
    uint32_t rs = reg(r);
    uint32_t rn = reg_not(r, rs);
    uint32_t rt = reg(r);
    if (pair) {
        if (size < 2)
            size = 2 + static_cast<uint32_t>(r.next() & 1);
        rt = 2u * static_cast<uint32_t>(r.range(15));
        rn = reg(r);
        while (rn == rt || rn == rt + 1 || rn == rs)
            rn = (rn + 1) % 31;
        c.base_reg = static_cast<int>(rn);
        c.base_value = data_base(r);
        return (size << 30) | 0x08200000u | acq | (rs << 16) | ((rt + 1) << 10) | (rn << 5) | rt;
    }
    c.base_reg = static_cast<int>(rn);
    c.base_value = data_base(r);
    return (size << 30) | 0x08007c00u | acq | (rs << 16) | (rn << 5) | rt;
}
uint32_t g_ldar_stlr(GenCtx &c)
{
    Rng &r = c.r;
    uint32_t size = static_cast<uint32_t>(r.range(4));
    uint32_t store = static_cast<uint32_t>(r.next() & 1);
    uint32_t rt = reg(r);
    uint32_t rn = reg_not(r, rt);
    c.base_reg = static_cast<int>(rn);
    c.base_value = data_base(r);
    return (size << 30) | (store ? 0x089ffc00u : 0x08dffc00u) | (rn << 5) | rt;
}
uint32_t g_scvtf_ucvtf(GenCtx &c)
{
    Rng &r = c.r;
    uint32_t sf = static_cast<uint32_t>(r.next() & 1);
    uint32_t u = static_cast<uint32_t>(r.next() & 1); /* 0=scvtf, 1=ucvtf */
    uint32_t ftype = static_cast<uint32_t>(r.range(2)); /* 0=S, 1=D */
    uint32_t rd = static_cast<uint32_t>(r.range(32));
    uint32_t rn = reg(r);
    /* Force negative 32-bit sign bit frequently to cover SCVTF Dd/Sd, Wn sign-extension */
    if (!sf && (r.next() & 1)) {
        c.base_reg = static_cast<int>(rn);
        c.base_value = 0x80000000ULL | (r.next() & 0x7fffffffULL);
    }
    return (sf << 31) | 0x1e220000u | (ftype << 22) | (u << 16) | (rn << 5) | rd;
}
uint32_t g_vldr_reg(GenCtx &c)
{
    Rng &r = c.r;
    /* LDR Bt/Ht/St/Dt/Qt, [Xn, Xm/Wm, UXTW/SXTW/LSL] */
    static const uint32_t kSizeOpc[5][2] = {
        {0, 1}, {1, 1}, {2, 1}, {3, 1}, {0, 3}
    };
    const unsigned pick = static_cast<unsigned>(r.range(5));
    const uint32_t sz = kSizeOpc[pick][0];
    const uint32_t opc = kSizeOpc[pick][1];
    uint32_t vt = static_cast<uint32_t>(r.range(32));
    uint32_t rn = reg(r);
    uint32_t rm = reg_not(r, rn);
    uint32_t opt = (r.next() & 1) ? 3u : 2u; /* 3=LSL, 2=UXTW */
    uint32_t s = static_cast<uint32_t>(r.next() & 1);
    c.base_reg = static_cast<int>(rn);
    c.base_value = data_base(r);
    /* Keep index small via rm = rn? No, use xzr (31) or small index: set rn=data_base and rm=31 */
    rm = 31;
    return (sz << 30) | 0x3c200800u | (opc << 22) | (rm << 16) | (opt << 13) | (s << 12) |
           (rn << 5) | vt;
}

struct Tmpl {
    const char *name;
    uint32_t (*gen)(GenCtx &);
};
const Tmpl kTemplates[] = {
    {"extr", g_extr},          {"sext", g_sext},          {"sbfm", g_sbfm},
    {"ubfm", g_ubfm},          {"bfxil", g_bfxil},        {"bfi", g_bfi},
    {"add_ext", g_add_ext},    {"add_shift", g_add_shift}, {"adc", g_adc},
    {"condsel", g_condsel},    {"ccmp_reg", g_ccmp_reg},  {"ccmp_imm", g_ccmp_imm},
    {"madd", g_madd},          {"mulh", g_mulh},          {"div", g_div},
    {"dp1", g_dp1},            {"rbit", g_rbit},          {"shift_reg", g_shift_reg}, {"shift_imm", g_shift_imm},
    {"movi", g_movi},          {"pacga", g_pacga},
    {"vlogic", g_vlogic},      {"addp", g_addp},          {"zipuzptrn", g_zipuzptrn},
    {"ushl", g_ushl},          {"ext", g_ext},            {"dup_elem", g_dup_elem},
    {"dup_gen", g_dup_gen},    {"tbl", g_tbl},            {"aes", g_aes},
    {"sha3", g_sha3},          {"sha2", g_sha2},          {"ldr_imm", g_ldr_imm},
    {"ldr_unscaled", g_ldr_unscaled}, {"ldr_pre", g_ldr_pre},
    {"ldr_post", g_ldr_post},  {"ldp", g_ldp},            {"vldr_imm", g_vldr_imm},
    {"vldr_unscaled", g_vldr_unscaled}, {"vldr_pre", g_vldr_pre},
    {"vldr_post", g_vldr_post}, {"vpair", g_vpair}, {"vldr_reg", g_vldr_reg},
    {"scvtf_ucvtf", g_scvtf_ucvtf},
    {"lse_at", g_lse_at}, {"lse_cas", g_lse_cas}, {"lse_casp", g_lse_casp},
    {"excl_ld", g_excl_ld}, {"excl_st", g_excl_st}, {"ldar_stlr", g_ldar_stlr},
};

/* 100 instruction words sampled from kernelcache functions on the -6067 KAT
 * call chain (reachable function starts from the M1.29 audit: 0x8c209ec,
 * 0x8c4de78, 0x8c66fb0, 0x8c67728, 0x8c5e3ec, 0x8c623e0, 0x8c53ef8, 0x8c2431c,
 * 0x8c6a83c, 0x8c56d58, 0x8c33904, 0x8c5f598, 0x8c41c3c), non-branch,
 * non-system, unique words, fixed shuffle seed. */
const uint32_t kKcWords[] = {
0x9a900129u, 0xaa1303e0u, 0x91004109u, 0xaa1603e1u, 0x52800400u, 0xaa1403e8u, 0xaa0103f3u,
0xfa421800u, 0xf9400116u, 0xaa1503e0u, 0xcb030014u, 0xf2e21088u, 0xf2e42114u, 0x9ac00908u,
0xf100031fu, 0xaa0403f8u, 0xaa1603e0u, 0x6f00e400u, 0x8b0802d0u, 0xaa0103e0u, 0xad0003e0u,
0xd288420au, 0xf800842au, 0xf84106b7u, 0xf2e1084au, 0xf100081fu, 0x8b090110u, 0xaa1303fbu,
0x8a050011u, 0x91002120u, 0x9a90037bu, 0x8b28c01bu, 0x910043fdu, 0xaa0303e1u, 0xd37be800u,
0xd10243ffu, 0x8b000030u, 0x910003e8u, 0xd37ceee8u, 0xd10006e8u, 0x910003e1u, 0x1a9f17e2u,
0x8a080029u, 0xaa1303e2u, 0xdac00d08u, 0xd37df069u, 0x7100001fu, 0x910403fdu, 0xaa1303e1u,
0xf2fd9971u, 0x910143fdu, 0x911fd210u, 0xaa0403f1u, 0x91006109u, 0xf2fd8971u, 0x8b20c034u,
0xf2d08426u, 0xaa0203f4u, 0x910083fdu, 0xd2908428u, 0xf9000028u, 0xf84186d8u, 0x8b000d2cu,
0xeb29c13fu, 0xd1002128u, 0x91019210u, 0x9bce7c98u, 0xf94002c8u, 0xf100051fu, 0xf81f8509u,
0xd37df000u, 0x9a9f851au, 0x910013e0u, 0x9b0e7c97u, 0x9bcc7e15u, 0xf1000758u, 0xaa0903f1u,
0xeb28c11fu, 0xf2a10846u, 0x9bcb7d27u, 0xaa0103f6u, 0xd10143ffu, 0x91008117u, 0x8b080010u,
0xaa1803e2u, 0xd10103ffu, 0xf9400008u, 0xf2e4d1d1u, 0xaa0203e1u, 0xf2e84206u, 0xd10443ffu,
0xf2a84208u, 0x8b080c01u, 0x8a060021u, 0xd10183ffu, 0xaa0103f7u, 0xd1002028u, 0xf2c84214u,
0xf100041fu, 0x8b1706e1u,
};

struct State {
    CpuRegs regs;
    uint8_t data[kDataSize];
    uint8_t mirror[kMirrorSize];
};

struct Trial {
    const char *name;
    uint32_t word;
    uint32_t uidx; /* unique slot index */
};

void fill_state(Rng &r, const Trial &tr, GenCtx *c, State &st, uint64_t slot)
{
    std::memset(&st.regs, 0, sizeof(st.regs));
    if (c != nullptr) {
        for (int i = 0; i < 31; ++i)
            st.regs.x[i] = r.next();
        st.regs.sp = r.next();
    } else {
        /* Sampled kernelcache instructions may be loads/stores with small
         * immediate offsets from any GPR or SP: keep every base register in
         * the data region (offsets in the sample are <= 0xa60) so the access
         * stays mapped and the compared memory is the data region itself. */
        auto addr = [&r]() {
            return kData + 0x400 + r.range((0x3400 - 0x400) / 16) * 16;
        };
        for (int i = 0; i < 31; ++i)
            st.regs.x[i] = addr();
        st.regs.sp = addr();
    }
    st.regs.nzcv = static_cast<uint32_t>(r.range(16) << 28);
    for (int i = 0; i < 32; ++i) {
        st.regs.v[i].lo = r.next();
        st.regs.v[i].hi = r.next();
    }
    if (c != nullptr && c->base_reg >= 0)
        st.regs.x[c->base_reg] = c->base_value;
    r.fill(st.data, sizeof(st.data));
    r.fill(st.mirror, sizeof(st.mirror));
    (void)tr;
    (void)slot;
}

void load_state(const State &st, uint64_t slot, uint32_t word)
{
    std::memcpy(g_ram + (kData - kRamBase), st.data, kDataSize);
    std::memcpy(g_mirror, st.mirror, kMirrorSize);
    uint8_t *code = g_ram + (slot - kRamBase);
    std::memset(code, 0, 16);
    std::memcpy(code, &word, 4);
    uint32_t hlt = kHlt;
    std::memcpy(code + 4, &hlt, 4);
}

void report_diff(const Trial &tr, uint64_t slot, const char *what, uint64_t a, uint64_t b)
{
    ++g_failures;
    if (g_printed < 30) {
        ++g_printed;
        std::fprintf(stderr, "DIFF %s word=0x%08x slot=0x%llx %s interp=0x%llx jit=0x%llx\n",
                     tr.name, tr.word, (unsigned long long)slot, what,
                     (unsigned long long)a, (unsigned long long)b);
    }
}

void run_trial(LibXlt &lib, HostOps &ops, const Trial &tr, uint64_t slot, const State &st)
{
    std::string err;
    CpuRegs r1 = st.regs;
    r1.pc = slot;
    load_state(st, slot, tr.word);
    P2Engine engine(&ops, &r1);
    engine.set_slice_mode(true);
    const int irc = engine.step_one(&err);
    ++g_checks;
    if (irc != 0) {
        report_diff(tr, slot, "interp_rc", static_cast<uint64_t>(irc), 0);
        std::fprintf(stderr, "  err=%s\n", err.c_str());
        return;
    }
    ++g_checks;
    if (r1.pc != slot + 4) {
        report_diff(tr, slot, "interp_pc", r1.pc, slot + 4);
    }
    uint8_t data1[kDataSize], mirror1[kMirrorSize];
    std::memcpy(data1, g_ram + (kData - kRamBase), kDataSize);
    std::memcpy(mirror1, g_mirror, kMirrorSize);

    CpuRegs r2 = st.regs;
    r2.pc = slot;
    load_state(st, slot, tr.word);
    Stats stats{};
    const int jrc = lib.run(&r2, 0, false, &stats, &err);
    ++g_checks;
    if (jrc != 0 || !r2.halted) {
        report_diff(tr, slot, "jit_rc", static_cast<uint64_t>(jrc), r2.halted);
        std::fprintf(stderr, "  err=%s\n", err.c_str());
        return;
    }
    for (int i = 0; i < 31; ++i) {
        ++g_checks;
        if (r1.x[i] != r2.x[i])
            report_diff(tr, slot, ("x" + std::to_string(i)).c_str(), r1.x[i], r2.x[i]);
    }
    ++g_checks;
    if (r1.sp != r2.sp)
        report_diff(tr, slot, "sp", r1.sp, r2.sp);
    ++g_checks;
    if (r1.nzcv != r2.nzcv)
        report_diff(tr, slot, "nzcv", r1.nzcv, r2.nzcv);
    for (int i = 0; i < 32; ++i) {
        ++g_checks;
        if (r1.v[i].lo != r2.v[i].lo || r1.v[i].hi != r2.v[i].hi)
            report_diff(tr, slot, ("v" + std::to_string(i)).c_str(), r1.v[i].lo, r2.v[i].lo);
    }
    ++g_checks;
    if (std::memcmp(data1, g_ram + (kData - kRamBase), kDataSize) != 0)
        report_diff(tr, slot, "data_mem", 0, 1);
    ++g_checks;
    if (std::memcmp(mirror1, g_mirror, kMirrorSize) != 0)
        report_diff(tr, slot, "mirror_mem", 0, 1);
}

} // namespace

int main()
{
    uint64_t seed = 0x5EED1234ULL;
    if (const char *e = std::getenv("XLT_DIFF_SEED"))
        seed = std::strtoull(e, nullptr, 0);
    const uint32_t ttrials = 16;
    const uint32_t strials = 4;

    g_ram = static_cast<uint8_t *>(std::calloc(1, kRamSize));
    if (g_ram == nullptr)
        return 2;
    HostOps ops{};
    ops.ram = g_ram;
    ops.ram_base = kRamBase;
    ops.ram_size = kRamSize;
    ops.read_mem = read_mem;
    ops.write_mem = write_mem;
    ops.semihost = semihost;
    ops.fatal = fatal;

    LibXlt lib(ops);
    std::string err;
    if (!lib.init(&err)) {
        std::fprintf(stderr, "LibXlt init failed: %s\n", err.c_str());
        return 2;
    }

    Rng rng(seed);
    uint64_t slot = kCodeBase;
    uint32_t cases = 0;

    std::fprintf(stderr, "p2_diff_fuzz: seed=0x%llx templates=%zu x %u, kc-samples=%zu x %u\n",
                 (unsigned long long)seed, sizeof(kTemplates) / sizeof(kTemplates[0]), ttrials,
                 sizeof(kKcWords) / sizeof(kKcWords[0]), strials);

    for (const Tmpl &t : kTemplates) {
        for (uint32_t n = 0; n < ttrials; ++n) {
            GenCtx c(rng);
            uint32_t word = t.gen(c);
            Trial tr{t.name, word, 0};
            State st;
            slot += 16;
            if (slot + 16 >= kData) {
                std::fprintf(stderr, "code slots exhausted\n");
                return 2;
            }
            fill_state(rng, tr, &c, st, slot);
            run_trial(lib, ops, tr, slot, st);
            ++cases;
        }
    }
    for (uint32_t w : kKcWords) {
        for (uint32_t n = 0; n < strials; ++n) {
            Trial tr{"kc_sample", w, 0};
            State st;
            slot += 16;
            if (slot + 16 >= kData) {
                std::fprintf(stderr, "code slots exhausted\n");
                return 2;
            }
            fill_state(rng, tr, nullptr, st, slot);
            run_trial(lib, ops, tr, slot, st);
            ++cases;
        }
    }

    std::fprintf(stderr, "p2_diff_fuzz: cases=%u checks=%d failures=%d\n", cases, g_checks,
                 g_failures);
    std::free(g_ram);
    return g_failures == 0 ? 0 : 1;
}
