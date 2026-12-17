// SPDX-License-Identifier: MIT
/*
 * p2_lse_umin_test.cpp — LSE atomic-lookup audit: LDUMAX/LDUMIN unsigned
 * comparison (including 64-bit operands with bit 63 set), plus a walk over
 * every LDADD/LDCLR/LDEOR/LDSET/LDSMAX/LDSMIN/LDUMIN/LDUMAX/SWP op and
 * b/h/w/x size in decode, the interpreter and JIT.
 *
 * Root cause fixed in vec.cpp xlt_lse_op(): the non-signed min/max branch
 * compared operands through int64_t, so 64-bit unsigned ops treated bit 63
 * as a sign bit (e.g. umax(0x8000000000000000, 1) returned 1).  QEMU uses
 * tcg_gen_atomic_fetch_umax/umin_i64 (MO_SIGN clear), i.e. unsigned compare.
 *
 * The real kernel words exercised on the 4f path (pmap_enter_options: ldseth
 * / ldadd / ldseta / ldclrl; WFE loop: swpal) are included as decode checks.
 */
#include "decode.h"
#include "libxlt.h"
#include "p2.h"
#include "vec.h"
#include "xlt.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace
{

using namespace xlt;

int g_checks = 0;
int g_failures = 0;

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        ++g_checks;                                                                                \
        if (!(condition)) {                                                                        \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);              \
            ++g_failures;                                                                          \
        }                                                                                          \
    } while (0)

constexpr uint64_t kRamBase = 0x70000000ULL;
constexpr uint64_t kRamSize = 0x100000ULL;
constexpr uint64_t kCode = kRamBase + 0x1000;
constexpr uint64_t kData = kRamBase + 0x10000;
constexpr uint32_t kHlt = 0xd4400000u;

/* LDADD-family encoding: size 111000 A R 1 Rs opc 00 Rn Rt. */
uint32_t lse_rmw(unsigned bytes, unsigned opc, unsigned rs, unsigned rn, unsigned rt,
                 unsigned order = 0)
{
    unsigned sc = 0;
    while ((1u << sc) < bytes)
        ++sc;
    const unsigned a = (order & 1u) ? 1u : 0u;
    const unsigned r = (order & 2u) ? 1u : 0u;
    return (sc << 30) | (0x38u << 24) | (a << 23) | (r << 22) | (1u << 21) | (rs << 16) |
           (opc << 12) | (0 << 10) | (rn << 5) | rt;
}

/* Plain C reference for the LSE read-modify-write result. */
uint64_t ref_rmw(unsigned opc, unsigned bytes, uint64_t oldv, uint64_t srcv)
{
    const unsigned bits = bytes * 8;
    const uint64_t mask = bytes == 8 ? ~0ULL : ((1ULL << bits) - 1);
    const uint64_t a = oldv & mask, b = srcv & mask;
    switch (opc) {
    case 0: return (a + b) & mask;
    case 1: return (a & ~b) & mask;
    case 2: return (a ^ b) & mask;
    case 3: return (a | b) & mask;
    case 4: { /* smax */
        const int64_t sa = static_cast<int64_t>((a ^ (1ULL << (bits - 1))) - (1ULL << (bits - 1)));
        const int64_t sb = static_cast<int64_t>((b ^ (1ULL << (bits - 1))) - (1ULL << (bits - 1)));
        return (sa >= sb ? a : b) & mask;
    }
    case 5: { /* smin */
        const int64_t sa = static_cast<int64_t>((a ^ (1ULL << (bits - 1))) - (1ULL << (bits - 1)));
        const int64_t sb = static_cast<int64_t>((b ^ (1ULL << (bits - 1))) - (1ULL << (bits - 1)));
        return (sa <= sb ? a : b) & mask;
    }
    case 6: return (a >= b ? a : b) & mask; /* umax */
    case 7: return (a <= b ? a : b) & mask; /* umin */
    default: return b;                      /* swp */
    }
}

uint8_t *g_ram = nullptr;
uint64_t read_mem(void *, uint64_t addr, unsigned size)
{
    uint64_t v = 0;
    if (addr >= kRamBase && addr + size <= kRamBase + kRamSize)
        std::memcpy(&v, g_ram + (addr - kRamBase), size);
    return v;
}
void write_mem(void *, uint64_t addr, uint64_t value, unsigned size)
{
    if (addr >= kRamBase && addr + size <= kRamBase + kRamSize)
        std::memcpy(g_ram + (addr - kRamBase), &value, size);
}
void semihost(void *, CpuRegs *regs) { regs->halted = 1; }
void fatal(void *, const char *, int) { std::abort(); }

void test_helper()
{
    /* 64-bit unsigned comparisons with bit 63 set must not behave signed. */
    CHECK(xlt_lse_op(6, 8, 0x8000000000000000ULL, 1) == 0x8000000000000000ULL);
    CHECK(xlt_lse_op(7, 8, 0x8000000000000000ULL, 1) == 1);
    CHECK(xlt_lse_op(6, 8, 1, 0x8000000000000000ULL) == 0x8000000000000000ULL);
    CHECK(xlt_lse_op(7, 8, 1, 0x8000000000000000ULL) == 1);
    /* Signed ops keep the signed interpretation. */
    CHECK(xlt_lse_op(4, 8, 0x8000000000000000ULL, 1) == 1);
    CHECK(xlt_lse_op(5, 8, 0x8000000000000000ULL, 1) == 0x8000000000000000ULL);
    /* 32-bit: bit 31 set compares as larger unsigned, smaller signed. */
    CHECK(xlt_lse_op(6, 4, 0x80000000ULL, 1) == 0x80000000ULL);
    CHECK(xlt_lse_op(7, 4, 0x80000000ULL, 1) == 1);
    CHECK(xlt_lse_op(4, 4, 0x80000000ULL, 1) == 1);
    CHECK(xlt_lse_op(5, 4, 0x80000000ULL, 1) == 0x80000000ULL);
    /* byte/halfword unsigned comparisons. */
    CHECK(xlt_lse_op(6, 1, 0x80, 0x7f) == 0x80);
    CHECK(xlt_lse_op(7, 1, 0x80, 0x7f) == 0x7f);
    CHECK(xlt_lse_op(6, 2, 0x8000, 0x7fff) == 0x8000);
    CHECK(xlt_lse_op(7, 2, 0x8000, 0x7fff) == 0x7fff);
    /* Exhaustive small-sweep against the reference. */
    const uint64_t a[] = {0, 1, 0x7f, 0x80, 0xff, 0x7fff, 0x8000, 0xffff,
                          0x7fffffffULL, 0x80000000ULL, 0xffffffffULL,
                          0x7fffffffffffffffULL, 0x8000000000000000ULL, 0xffffffffffffffffULL};
    const uint64_t b[] = {0, 1, 0x80, 0xffffffffULL, 0x8000000000000000ULL, 0xffffffffffffffffULL};
    for (unsigned opc = 0; opc <= 8; ++opc)
        for (unsigned bytes : {1u, 2u, 4u, 8u})
            for (uint64_t x : a)
                for (uint64_t y : b)
                    CHECK(xlt_lse_op(opc, bytes, x, y) == ref_rmw(opc, bytes, x, y));
}

void test_decode()
{
    for (unsigned opc = 0; opc <= 8; ++opc) {
        for (unsigned sc = 0; sc < 4; ++sc) {
            const uint32_t w = lse_rmw(1u << sc, opc, 1, 3, 2);
            const Insn in = decode(0x1000, w);
            CHECK(!in.unsupported);
            CHECK(in.opcode == Opcode::kLseAt);
            CHECK(in.lse_op == opc);
            CHECK(in.access_width == (1u << sc));
            CHECK(in.lse_order == 0);
        }
    }
    /* Real kernel words from the 4f / WFE paths. */
    struct W {
        uint32_t word;
        unsigned opc, bytes, order;
    };
    const W real_words[] = {
        {0x78283168u, 3, 2, 0}, /* ldseth */
        {0x78283148u, 3, 2, 0}, /* ldseth */
        {0x78293108u, 3, 2, 0}, /* ldseth */
        {0xb8290108u, 0, 4, 0}, /* ldadd */
        {0xb8a93109u, 3, 4, 1}, /* ldseta */
        {0xb8691108u, 1, 4, 2}, /* ldclrl */
        {0xb8eb814au, 8, 4, 3}, /* swpal */
    };
    for (const W &e : real_words) {
        const Insn in = decode(0x1000, e.word);
        CHECK(in.opcode == Opcode::kLseAt);
        CHECK(in.lse_op == e.opc);
        CHECK(in.access_width == e.bytes);
        CHECK(in.lse_order == e.order);
    }
}

struct Machine {
    CpuRegs regs{};
    HostOps ops{};
    Machine()
    {
        ops.ram = g_ram;
        ops.ram_base = kRamBase;
        ops.ram_size = kRamSize;
        ops.read_mem = read_mem;
        ops.write_mem = write_mem;
        ops.semihost = semihost;
        ops.fatal = fatal;
        regs.pc = kCode;
        regs.sp = kRamBase + 0x80000;
    }
};

struct Case {
    unsigned opc;
    unsigned bytes;
    uint64_t mem;
    uint64_t src;
};

const Case kCases[] = {
    {0, 8, 5, 3},
    {1, 8, 0xff, 0x0f},
    {2, 8, 0xff, 0x55},
    {3, 8, 0x12, 0x40},
    {4, 8, 0x8000000000000000ULL, 1},
    {5, 8, 0x8000000000000000ULL, 1},
    {6, 8, 0x8000000000000000ULL, 1},
    {7, 8, 0x8000000000000000ULL, 1},
    {8, 8, 0x1122334455667788ULL, 0xaabbccddeeff0011ULL},
    {6, 4, 0x80000000ULL, 1},
    {7, 4, 0x80000000ULL, 1},
    {6, 2, 0x8000, 0x7fff},
    {7, 2, 0x8000, 0x7fff},
    {6, 1, 0x80, 0x7f},
    {7, 1, 0x80, 0x7f},
};

void run_case(Case c, bool jit)
{
    std::memset(g_ram, 0, kRamSize);
    uint32_t *code = reinterpret_cast<uint32_t *>(g_ram + (kCode - kRamBase));
    code[0] = lse_rmw(c.bytes, c.opc, 1, 3, 2);
    code[1] = kHlt;
    Machine m;
    m.regs.x[1] = c.src;
    m.regs.x[3] = kData;
    m.regs.x[2] = 0xdeadbeefdeadbeefULL;
    write_mem(nullptr, kData, c.mem, c.bytes);
    const uint64_t mask = c.bytes == 8 ? ~0ULL : ((1ULL << (c.bytes * 8)) - 1);
    const uint64_t want_old = c.mem & mask;
    const uint64_t want_mem = ref_rmw(c.opc, c.bytes, c.mem, c.src);
    if (!jit) {
        P2Engine engine(&m.ops, &m.regs);
        engine.set_slice_mode(true);
        std::string err;
        int rc = 0;
        for (int i = 0; i < 4 && !m.regs.halted; ++i)
            rc = engine.step_one(&err);
        CHECK(rc == 0);
        CHECK(m.regs.halted != 0);
    } else {
        LibXlt lib(m.ops);
        std::string err;
        CHECK(lib.init(&err));
        Stats stats{};
        CHECK(lib.run(&m.regs, 100, false, &stats, &err) == 0);
        CHECK(m.regs.halted != 0);
    }
    CHECK(m.regs.x[2] == want_old); /* old value returned (zero-extended) */
    CHECK(read_mem(nullptr, kData, c.bytes) == want_mem);
}

void test_interpreter()
{
    for (const Case &c : kCases)
        run_case(c, false);
}

void test_jit_parity()
{
    setenv("XLT_JIT_THRESHOLD", "1", 1);
    unsetenv("XLT_JIT_MMU");
    unsetenv("XLT_P2_FORCE");
    for (const Case &c : kCases)
        run_case(c, true);
    unsetenv("XLT_JIT_THRESHOLD");
}

} // namespace

int main()
{
    g_ram = static_cast<uint8_t *>(std::calloc(1, kRamSize));
    if (g_ram == nullptr)
        return 2;
    test_helper();
    test_decode();
    test_interpreter();
    test_jit_parity();
    std::free(g_ram);
    if (g_failures == 0) {
        std::printf("p2_lse_umin_test: pass (%d checks)\n", g_checks);
        return 0;
    }
    std::fprintf(stderr, "p2_lse_umin_test: %d/%d checks failed\n", g_failures, g_checks);
    return 1;
}
