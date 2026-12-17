// SPDX-License-Identifier: MIT
/*
 * p2_ldst_vec_audit_test.cpp — differential audit of the ld/st forms that previously went
 * through scalar-only paths and could be silently dropped: ldp/stp d/s (FP pairs), ldr/str q
 * (non-pair), ldur/stur q, ld1/st1 single-register, ldpsw, ldp/stp w pairs, ldp/stp q
 * pre/post-index and ld2/ld3/ld4 post-index.  Every case runs through the interpreter and
 * checks memory / registers against the Arm semantics.  Encodings are from llvm-mc 18.
 */
#include "libxlt.h"
#include "p2.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace xlt;
namespace {

constexpr uint64_t KB = 0x100000000ull;
constexpr size_t KS = 1u << 20;
constexpr uint64_t KC = KB + 0x1000;   /* code */
constexpr uint64_t DATA = KB + 0x8000; /* data */

int g_fail = 0;
const uint64_t ZERO_V[4][2] = {};
#define CHECK(c)                                                                                   \
    do {                                                                                           \
        if (!(c)) {                                                                                \
            std::fprintf(stderr, "FAIL %d: %s\n", __LINE__, #c);                                   \
            ++g_fail;                                                                              \
        }                                                                                          \
    } while (0)

std::vector<uint8_t> g_ram;

uint64_t get64(unsigned off)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < 8; ++i)
        v |= (uint64_t)g_ram[off + i] << (8 * i);
    return v;
}
uint32_t get32(unsigned off)
{
    uint32_t v = 0;
    for (unsigned i = 0; i < 4; ++i)
        v |= (uint32_t)g_ram[off + i] << (8 * i);
    return v;
}

/* Runs `code` at KC (terminated with `b .`), with `data` placed at DATA, and returns the
 * register file. */
CpuRegs run(const uint32_t *code, unsigned n, const std::vector<uint8_t> &data,
            const uint64_t (&vin)[4][2] = {}, bool jit = true)
{
    g_ram.assign(KS, 0);
    std::memcpy(g_ram.data() + (KC - KB), code, n * 4);
    std::memcpy(g_ram.data() + (DATA - KB), data.data(), data.size());
    HostOps ops{};
    ops.ram = g_ram.data();
    ops.ram_base = KB;
    ops.ram_size = KS;
    CpuRegs regs{};
    regs.pc = KC;
    regs.x[2] = DATA;
    regs.x[3] = DATA + 0x100;
    regs.x[4] = DATA + 0x200;
    regs.x[5] = DATA + 0x300;
    regs.x[6] = DATA + 0x400;
    regs.x[7] = DATA + 0x500;
    regs.x[8] = DATA + 0x600;
    for (int i = 0; i < 4; ++i) {
        regs.v[i].lo = vin[i][0];
        regs.v[i].hi = vin[i][1];
    }
    if (jit) {
        /* The accel path: LibXlt translates the block and JITs it (threshold 1 keeps the
         * test single-block so a stale block cannot hide the case). */
        setenv("XLT_JIT_THRESHOLD", "1", 1);
        LibXlt lib(ops);
        std::string err;
        if (!lib.init(&err)) {
            std::fprintf(stderr, "LibXlt init failed: %s\n", err.c_str());
            ++g_fail;
            return regs;
        }
        Stats stats{};
        (void)lib.run(&regs, n, false, &stats, &err);
        return regs;
    }
    P2Engine e(&ops, &regs);
    e.activate();
    e.set_slice_mode(true);
    std::string err;
    uint64_t steps = 0;
    (void)e.run(n, &steps, &err);
    return regs;
}

uint64_t rd64(const uint8_t *p, unsigned off)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < 8; ++i) v |= (uint64_t)p[off + i] << (8 * i);
    return v;
}
uint32_t rd32(const uint8_t *p, unsigned off)
{
    uint32_t v = 0;
    for (unsigned i = 0; i < 4; ++i) v |= (uint32_t)p[off + i] << (8 * i);
    return v;
}

/* LD2/LD3/LD4 .16b: lane k of register `lane` is byte (lane + k * nstruct). */
uint64_t deint64(const uint8_t *m, unsigned lane, unsigned nstruct)
{
    uint64_t v = 0;
    for (unsigned k = 0; k < 8; ++k) v |= (uint64_t)m[lane + k * nstruct] << (8 * k);
    return v;
}

std::vector<uint8_t> pattern(unsigned n, unsigned seed = 1)
{
    std::vector<uint8_t> m(n);
    for (unsigned i = 0; i < n; ++i) m[i] = (uint8_t)(seed + i * 3u + 1u);
    return m;
}

void case_ldp_d()
{
    for (int slice = 1; slice >= 0; --slice) {
        /* ldp d0,d1,[x2]; b . */
        static const uint32_t code[] = {0x6D400440u, 0x14000000u};
        const auto m = pattern(0x700, 0x40);
        const CpuRegs r = run(code, 2, m, ZERO_V, slice == 1);
        uint64_t a = 0, b = 0;
        std::memcpy(&a, m.data(), 8);
        std::memcpy(&b, m.data() + 8, 8);
        CHECK(r.v[0].lo == a);
        CHECK(r.v[0].hi == 0);
        CHECK(r.v[1].lo == b);
        CHECK(r.v[1].hi == 0);
    }
}

void case_stp_d()
{
    for (int slice = 1; slice >= 0; --slice) {
        /* stp d0,d1,[x3]; b . */
        static const uint32_t code[] = {0x6D000460u, 0x14000000u};
        const std::vector<uint8_t> m = pattern(0x700, 0x10);
        uint64_t v[4][2] = {};
        v[0][0] = 0xaaaabbbbccccddddULL;
        v[0][1] = 0x9999999999999999ULL;
        v[1][0] = 0x1122334455667788ULL;
        v[1][1] = 0x7777777777777777ULL;
        const CpuRegs r = run(code, 2, m, v, slice == 1);
        CHECK(r.v[0].lo == v[0][0]);  // unchanged
        CHECK(get64(0x8000 + 0x100) == v[0][0]);
        CHECK(get64(0x8000 + 0x108) == v[1][0]);
    }
}

void case_ldp_s()
{
    for (int slice = 1; slice >= 0; --slice) {
        /* ldp s0,s1,[x2]; b . */
        static const uint32_t code[] = {0x2D400440u, 0x14000000u};
        const auto m = pattern(0x700, 0x20);
        const CpuRegs r = run(code, 2, m, ZERO_V, slice == 1);
        CHECK(r.v[0].lo == rd32(m.data(), 0));
        CHECK(r.v[1].lo == rd32(m.data(), 4));
        CHECK(r.v[0].hi == 0 && r.v[1].hi == 0);
    }
}

void case_ldr_q()
{
    for (int slice = 1; slice >= 0; --slice) {
        /* ldr q0,[x4]; b . */
        static const uint32_t code[] = {0x3DC00080u, 0x14000000u};
        const auto m = pattern(0x700, 0x30);
        const CpuRegs r = run(code, 2, m, ZERO_V, slice == 1);
        uint64_t hi = 0;
        std::memcpy(&hi, m.data() + 8, 8);
        CHECK(r.v[0].lo == rd64(m.data(), 0x200));
        CHECK(r.v[0].hi == hi);
    }
}

void case_str_q()
{
    for (int slice = 1; slice >= 0; --slice) {
        /* str q0,[x5]; b . */
        static const uint32_t code[] = {0x3D8000A0u, 0x14000000u};
        const std::vector<uint8_t> m = pattern(0x700, 0x40);
        uint64_t v[4][2] = {};
        v[0][0] = 0x0123456789abcdefULL;
        v[0][1] = 0xfedcba9876543210ULL;
        (void)run(code, 2, m, v, slice == 1);
        CHECK(get64(0x8000 + 0x300) == v[0][0]);
        CHECK(get64(0x8000 + 0x308) == v[0][1]);
    }
}

void case_ldur_q()
{
    for (int slice = 1; slice >= 0; --slice) {
        /* ldur q0,[x4,#16]; b . */
        static const uint32_t code[] = {0x3CC10080u, 0x14000000u};
        const auto m = pattern(0x700, 0x50);
        const CpuRegs r = run(code, 2, m, ZERO_V, slice == 1);
        CHECK(r.v[0].lo == rd64(m.data(), 0x210));
        CHECK(r.v[0].hi == rd64(m.data(), 0x218));
    }
}

void case_ld1_single()
{
    for (int slice = 1; slice >= 0; --slice) {
        /* ld1 {v0.16b},[x6]; b . */
        static const uint32_t code[] = {0x4C4070C0u, 0x14000000u};
        const auto m = pattern(0x700, 0x60);
        const CpuRegs r = run(code, 2, m, ZERO_V, slice == 1);
        CHECK(r.v[0].lo == rd64(m.data(), 0x400));
        CHECK(r.v[0].hi == rd64(m.data(), 0x408));
    }
}

void case_st1_single()
{
    for (int slice = 1; slice >= 0; --slice) {
        /* st1 {v0.16b},[x6]; b . */
        static const uint32_t code[] = {0x4C0070C0u, 0x14000000u};
        const std::vector<uint8_t> m = pattern(0x700, 0x70);
        uint64_t v[4][2] = {};
        v[0][0] = 0x0123456789abcdefULL;
        v[0][1] = 0xfedcba9876543210ULL;
        (void)run(code, 2, m, v, slice == 1);
        CHECK(get64(0x8000 + 0x400) == v[0][0]);
        CHECK(get64(0x8000 + 0x408) == v[0][1]);
    }
}

void case_ld1_2d()
{
    for (int slice = 1; slice >= 0; --slice) {
        /* ld1 {v0.2d},[x6]; b . */
        static const uint32_t code[] = {0x4C407CC0u, 0x14000000u};
        const auto m = pattern(0x700, 0x80);
        const CpuRegs r = run(code, 2, m, ZERO_V, slice == 1);
        CHECK(r.v[0].lo == rd64(m.data(), 0x400));
        CHECK(r.v[0].hi == rd64(m.data(), 0x408));
    }
}

void case_ldpsw()
{
    for (int slice = 1; slice >= 0; --slice) {
        /* ldpsw x0,x1,[x2]; b . */
        static const uint32_t code[] = {0x69400440u, 0x14000000u};
        std::vector<uint8_t> m(0x40, 0);
        int32_t a = -2, b = 0x12345678;
        std::memcpy(m.data(), &a, 4);
        std::memcpy(m.data() + 4, &b, 4);
        const CpuRegs r = run(code, 2, m, ZERO_V, slice == 1);
        CHECK(r.x[0] == (uint64_t)(int64_t)a);
        CHECK(r.x[1] == (uint64_t)(int64_t)b);
    }
}

void case_ldp_w()
{
    for (int slice = 1; slice >= 0; --slice) {
        /* ldp w0,w1,[x2]; b . */
        static const uint32_t code[] = {0x29400440u, 0x14000000u};
        std::vector<uint8_t> m(0x40, 0);
        uint32_t a = 0xdeadbeef, b = 0x12345678;
        std::memcpy(m.data(), &a, 4);
        std::memcpy(m.data() + 4, &b, 4);
        const CpuRegs r = run(code, 2, m, ZERO_V, slice == 1);
        CHECK(r.x[0] == a);
        CHECK(r.x[1] == b);
    }
}

void case_ldp_q_pre()
{
    for (int slice = 1; slice >= 0; --slice) {
        /* ldp q0,q1,[x2,#32]!; b . */
        static const uint32_t code[] = {0xADC10440u, 0x14000000u};
        const auto m = pattern(0x700, 0x90);
        const CpuRegs r = run(code, 2, m, ZERO_V, slice == 1);
        CHECK(r.x[2] == DATA + 32);
        CHECK(r.v[0].lo == rd64(m.data(), 0x20));
        CHECK(r.v[0].hi == rd64(m.data(), 0x28));
        CHECK(r.v[1].lo == rd64(m.data(), 0x30));
        CHECK(r.v[1].hi == rd64(m.data(), 0x38));
    }
}

void case_ldp_q_post()
{
    for (int slice = 1; slice >= 0; --slice) {
        /* ldp q0,q1,[x2],#32; b . */
        static const uint32_t code[] = {0xACC10440u, 0x14000000u};
        const auto m = pattern(0x700, 0x90);
        const CpuRegs r = run(code, 2, m, ZERO_V, slice == 1);
        CHECK(r.x[2] == DATA + 32);
        CHECK(r.v[0].lo == rd64(m.data(), 0));
        CHECK(r.v[1].lo == rd64(m.data(), 16));
    }
}

void case_ld2_post()
{
    for (int slice = 1; slice >= 0; --slice) {
        /* ld2 {v0.16b,v1.16b},[x7],#32; b . */
        static const uint32_t code[] = {0x4CDF80E0u, 0x14000000u};
        const auto m = pattern(0x700, 0xA0);
        const CpuRegs r = run(code, 2, m, ZERO_V, slice == 1);
        CHECK(r.v[0].lo == deint64(m.data() + 0x500, 0, 2));
        CHECK(r.v[0].hi == deint64(m.data() + 0x500 + 16, 0, 2));
        CHECK(r.v[1].lo == deint64(m.data() + 0x500, 1, 2));
        CHECK(r.v[1].hi == deint64(m.data() + 0x500 + 16, 1, 2));
        CHECK(r.x[7] == DATA + 0x500 + 32);
    }
}

void case_ld3_post()
{
    for (int slice = 1; slice >= 0; --slice) {
        /* ld3 {v0,v1,v2},[x7],#48; b . */
        static const uint32_t code[] = {0x4CDF40E0u, 0x14000000u};
        const auto m = pattern(0x700, 0xB0);
        const CpuRegs r = run(code, 2, m, ZERO_V, slice == 1);
        for (int lane = 0; lane < 3; ++lane) {
            CHECK(r.v[lane].lo == deint64(m.data() + 0x500, lane, 3));
            CHECK(r.v[lane].hi == deint64(m.data() + 0x500 + 24, lane, 3));
        }
        CHECK(r.x[7] == DATA + 0x500 + 48);
    }
}

void case_ld4_post()
{
    for (int slice = 1; slice >= 0; --slice) {
        /* ld4 {v0..v3},[x7],#64; b . */
        static const uint32_t code[] = {0x4CDF00E0u, 0x14000000u};
        const auto m = pattern(0x700, 0xC0);
        const CpuRegs r = run(code, 2, m, ZERO_V, slice == 1);
        for (int lane = 0; lane < 4; ++lane) {
            CHECK(r.v[lane].lo == deint64(m.data() + 0x500, lane, 4));
            CHECK(r.v[lane].hi == deint64(m.data() + 0x500 + 32, lane, 4));
        }
        CHECK(r.x[7] == DATA + 0x500 + 64);
    }
}


void case_stur_q()
{
    /* stur q0,[x4,#16]; b . */
    static const uint32_t code[] = {0x3C810080u, 0x14000000u};
    const std::vector<uint8_t> m = pattern(0x700, 0x40);
    uint64_t v[4][2] = {};
    v[0][0] = 0x0123456789abcdefULL;
    v[0][1] = 0xfedcba9876543210ULL;
    (void)run(code, 2, m, v);
    CHECK(get64(0x8000 + 0x210) == v[0][0]);
    CHECK(get64(0x8000 + 0x218) == v[0][1]);
}

void case_st2_post()
{
    /* st2 {v0.16b,v1.16b},[x7],#32; b . - the stored 32 bytes are the interleaved v0/v1. */
    static const uint32_t code[] = {0x4C9F80E0u, 0x14000000u};
    const std::vector<uint8_t> m = pattern(0x700, 0x50);
    uint64_t v[4][2] = {};
    v[0][0] = 0x0102030405060708ULL;
    v[0][1] = 0x090a0b0c0d0e0f10ULL;
    v[1][0] = 0x1112131415161718ULL;
    v[1][1] = 0x191a1b1c1d1e1f20ULL;
    const CpuRegs r = run(code, 2, m, v);
    CHECK(r.x[7] == DATA + 0x500 + 32);
    /* v0 lane k at byte 2k, v1 lane k at byte 2k+1. */
    for (unsigned k = 0; k < 8; ++k) {
        CHECK(g_ram[(DATA - KB) + 0x500 + 2 * k] == (uint8_t)(v[0][0] >> (8 * k)));
        CHECK(g_ram[(DATA - KB) + 0x500 + 2 * k + 1] == (uint8_t)(v[1][0] >> (8 * k)));
    }
}

void case_st3_post()
{
    /* st3 {v0.16b,v1.16b,v2.16b},[x7],#48; b . */
    static const uint32_t code[] = {0x4C9F40E0u, 0x14000000u};
    const std::vector<uint8_t> m = pattern(0x700, 0x60);
    uint64_t v[4][2] = {};
    v[0][0] = 0x0102030405060708ULL;
    v[1][0] = 0x1112131415161718ULL;
    v[2][0] = 0x2122232425262728ULL;
    const CpuRegs r = run(code, 2, m, v);
    CHECK(r.x[7] == DATA + 0x500 + 48);
    for (unsigned k = 0; k < 3; ++k) {
        uint64_t want = v[k][0];
        for (unsigned b = 0; b < 3; ++b)
            CHECK(g_ram[(DATA - KB) + 0x500 + 3 * b + k] == (uint8_t)(want >> (8 * b)));
    }
}

void case_st4_post()
{
    /* st4 {v0..v3},[x7],#64; b . */
    static const uint32_t code[] = {0x4C9F00E0u, 0x14000000u};
    const std::vector<uint8_t> m = pattern(0x700, 0x70);
    uint64_t v[4][2] = {};
    v[0][0] = 0x0102030405060708ULL;
    v[1][0] = 0x1112131415161718ULL;
    v[2][0] = 0x2122232425262728ULL;
    v[3][0] = 0x3132333435363738ULL;
    const CpuRegs r = run(code, 2, m, v);
    CHECK(r.x[7] == DATA + 0x500 + 64);
    for (unsigned k = 0; k < 4; ++k) {
        uint64_t want = v[k][0];
        for (unsigned b = 0; b < 4; ++b)
            CHECK(g_ram[(DATA - KB) + 0x500 + 4 * b + k] == (uint8_t)(want >> (8 * b)));
    }
}


void case_ldr_narrow()
{
    /* ldr b/h/s/d v0,[x4]: the scalar load zero-extends into the Q register. */
    struct { uint32_t ld, st; unsigned bytes; } forms[] = {
        {0x3D400080u, 0x3D0000A0u, 1}, {0x7D400080u, 0x7D0000A0u, 2},
        {0xBD400080u, 0xBD0000A0u, 4}, {0xFD400080u, 0xFD0000A0u, 8}};
    for (const auto &f : forms) {
        const auto m = pattern(0x700, 0x10 + f.bytes);
        const uint32_t code[] = {f.ld, 0x14000000u};
        const CpuRegs r = run(code, 2, m);
        uint64_t want = 0;
        for (unsigned i = 0; i < f.bytes; ++i) want |= (uint64_t)m[0x200 + i] << (8 * i);
        CHECK(r.v[0].lo == want);
        CHECK(r.v[0].hi == 0);
        const uint32_t code_st[] = {f.st, 0x14000000u};
        uint64_t v[4][2] = {};
        v[0][0] = 0xa1a2a3a4a5a6a7a8ULL;
        v[0][1] = 0xb1b2b3b4b5b6b7b8ULL;
        (void)run(code_st, 2, m, v);
        for (unsigned i = 0; i < f.bytes; ++i) {
            CHECK(g_ram[(DATA - KB) + 0x300 + i] == (uint8_t)(v[0][0] >> (8 * i)));
        }
        /* The byte after the store keeps the pattern's value. */
        CHECK(g_ram[(DATA - KB) + 0x300 + f.bytes] ==
              (uint8_t)(0x10 + f.bytes + (0x300 + f.bytes) * 3u + 1u));
    }
}

void case_ldp_d_pre_post()
{
    /* ldp d0,d1,[x2,#16]! then ldp d0,d1,[x2],#16 - offsets and writeback for D pairs. */
    {
        const uint32_t code[] = {0x6DC10440u, 0x14000000u};
        const auto m = pattern(0x700, 0x30);
        const CpuRegs r = run(code, 2, m);
        CHECK(r.x[2] == DATA + 16);
        CHECK(r.v[0].lo == rd64(m.data(), 0x10));
        CHECK(r.v[0].hi == 0);
        CHECK(r.v[1].lo == rd64(m.data(), 0x18));
    }
    {
        const uint32_t code[] = {0x6CC10440u, 0x14000000u};
        const auto m = pattern(0x700, 0x30);
        const CpuRegs r = run(code, 2, m);
        CHECK(r.x[2] == DATA + 16);
        CHECK(r.v[0].lo == rd64(m.data(), 0));
        CHECK(r.v[1].lo == rd64(m.data(), 8));
    }
    {
        /* stp s0,s1,[x3],#8 */
        const uint32_t code[] = {0x2C810460u, 0x14000000u};
        const std::vector<uint8_t> m = pattern(0x700, 0x30);
        uint64_t v[4][2] = {};
        v[0][0] = 0x11223344ULL;
        v[1][0] = 0x55667788ULL;
        const CpuRegs r = run(code, 2, m, v);
        CHECK(r.x[3] == DATA + 0x100 + 8);
        CHECK(get32(0x8000 + 0x100) == 0x11223344u);
        CHECK(get32(0x8000 + 0x104) == 0x55667788u);
    }
    {
        /* stp d0,d1,[x3,#-16]! */
        const uint32_t code[] = {0x6DBF0460u, 0x14000000u};
        const std::vector<uint8_t> m = pattern(0x700, 0x30);
        uint64_t v[4][2] = {};
        v[0][0] = 0x0102030405060708ULL;
        v[1][0] = 0x1112131415161718ULL;
        const CpuRegs r = run(code, 2, m, v);
        CHECK(r.x[3] == DATA + 0x100 - 16);
        CHECK(get64(0x8000 + 0x100 - 16) == v[0][0]);
        CHECK(get64(0x8000 + 0x100 - 8) == v[1][0]);
    }
}

}  // namespace

int main()
{
    case_ldp_d();
    case_stp_d();
    case_ldp_s();
    case_ldr_q();
    case_str_q();
    case_ldur_q();
    case_ld1_single();
    case_st1_single();
    case_ld1_2d();
    case_ldpsw();
    case_ldp_w();
    case_ldp_q_pre();
    case_ldp_q_post();
    case_ld2_post();
    case_ld3_post();
    case_ld4_post();
    case_stur_q();
    case_st2_post();
    case_st3_post();
    case_st4_post();
    case_ldr_narrow();
    case_ldp_d_pre_post();
    if (g_fail) {
        std::fprintf(stderr, "p2_ldst_vec_audit_test: %d failure(s)\n", g_fail);
        return 1;
    }
    std::printf("p2_ldst_vec_audit_test: all checks passed\n");
    return 0;
}
